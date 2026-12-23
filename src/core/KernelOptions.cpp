#include "alfs/core/KernelOptions.hpp"

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/PackageNode.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alfs::core
{
namespace
{
/// @brief Delimiter of the here-document that feeds the settings to the shell loops.
constexpr std::string_view kSettingsDelimiter = "ALFS_KERNEL_OPTIONS_EOF";

/// @brief One processor family of the 32-bit x86 kernel ("Processor family" choice).
struct X86KernelCpu
{
    /// @brief Kconfig symbol without `CONFIG_`.
    std::string_view symbol;
    /// @brief Whether its kernel needs an i686 (`X86_MINIMUM_CPU_FAMILY` 6).
    bool needs_i686;
};

/// @brief The families of `arch/x86/Kconfig.cpu` since Linux 6.15, in Kconfig order.
constexpr std::array<X86KernelCpu, 17> kX86KernelCpus = {{
    {.symbol = "M586TSC", .needs_i686 = false},
    {.symbol = "M586MMX", .needs_i686 = false},
    {.symbol = "M686", .needs_i686 = true},
    {.symbol = "MPENTIUMII", .needs_i686 = true},
    {.symbol = "MPENTIUMIII", .needs_i686 = true},
    {.symbol = "MPENTIUMM", .needs_i686 = true},
    {.symbol = "MPENTIUM4", .needs_i686 = true},
    {.symbol = "MK6", .needs_i686 = false},
    {.symbol = "MK7", .needs_i686 = true},
    {.symbol = "MCRUSOE", .needs_i686 = false},
    {.symbol = "MEFFICEON", .needs_i686 = true},
    {.symbol = "MGEODEGX1", .needs_i686 = false},
    {.symbol = "MGEODE_LX", .needs_i686 = false},
    {.symbol = "MCYRIXIII", .needs_i686 = false},
    {.symbol = "MVIAC3_2", .needs_i686 = true},
    {.symbol = "MVIAC7", .needs_i686 = true},
    {.symbol = "MATOM", .needs_i686 = true},
}};

/// @brief Families that Linux 6.15 removed from the choice. They are switched off too,
///        so that an older kernel version cannot keep one of them on.
constexpr std::array<std::string_view, 8> kRemovedX86KernelCpus = {
    "M486SX", "M486", "M586", "MELAN", "MWINCHIPC6", "MWINCHIP3D", "MK8", "MCORE2"};

/// @brief Kconfig symbol of the 64-bit x86 kernel.
constexpr std::string_view k64BitSymbol = "64BIT";

/// @brief Kconfig symbol of the 32-bit kernel's high memory support. The LFS book's kernel
///        page asks a 32-bit system for it ("able to use up to 4GB physical RAM"); Linux
///        leaves it off, and the kernel then uses only about 880 MB of RAM.
constexpr std::string_view kHighMemorySymbol = "HIGHMEM4G";

/// @brief Returns the symbol of a settings line (its first word).
/// @param setting `SYMBOL action [parent]` line.
/// @return The symbol.
/// @throws None.
std::string_view setting_symbol(std::string_view setting)
{
    return setting.substr(0, setting.find(' '));
}

/// @brief Tells whether a symbol is a current or removed 32-bit processor family.
/// @param symbol Kconfig symbol without `CONFIG_`.
/// @return True for a member of the processor family choice of any kernel version.
/// @throws None.
bool is_any_x86_32_kernel_cpu(std::string_view symbol)
{
    return is_x86_32_kernel_cpu(symbol) ||
           std::ranges::find(kRemovedX86KernelCpus, symbol) != kRemovedX86KernelCpus.end();
}

/// @brief Names a set of accepted states for a conflict message, such as `y or m`.
///
/// @param allowed Accepted states.
/// @param value Value of a value option.
/// @return Readable states.
/// @throws None.
std::string describe_states(std::uint8_t allowed, std::string_view value)
{
    if (allowed == 0)
    {
        return "\"" + std::string(value) + "\"";
    }
    std::string states;
    for (const auto &[bit, name] :
         {std::pair{kKernelStateBuiltin, "y"}, std::pair{kKernelStateModule, "m"},
          std::pair{kKernelStateOff, "n"}})
    {
        if ((allowed & bit) != 0)
        {
            states += (states.empty() ? "" : " or ") + std::string(name);
        }
    }
    return states;
}

/// @brief Returns the setting word of an action, or an empty view when nothing is set.
///
/// @param action Action.
/// @return `y`, `m`, `ym`, `n`, `nm`, or empty.
/// @throws None.
std::string_view setting_word(KernelOptionAction action)
{
    switch (action)
    {
    case KernelOptionAction::Enable:
        return "y";
    case KernelOptionAction::Module:
        return "m";
    case KernelOptionAction::EnableOrModule:
        return "ym";
    case KernelOptionAction::Disable:
        return "n";
    case KernelOptionAction::NotBuiltin:
        return "nm";
    case KernelOptionAction::Optional:
    case KernelOptionAction::Manual:
    case KernelOptionAction::Conflict:
        break;
    }
    return {};
}

/// @brief Adds one package's option to its merged requirement.
///
/// @param requirement Entry of the symbol; empty `packages` for a new one.
/// @param option Option of the package.
/// @param package Node ID of the package.
/// @throws None.
void merge_option(KernelRequirement &requirement, const KernelOption &option,
                  const std::string &package)
{
    if (requirement.packages.empty())
    {
        requirement.symbol = option.symbol;
        requirement.allowed = option.allowed;
        requirement.value = option.value;
        requirement.prompt = option.prompt;
        requirement.menu_path = option.menu_path;
        requirement.depends_on = option.depends_on;
    }
    else if (requirement.depends_on != option.depends_on)
    {
        // A package that asks without a condition (or under another one) wins.
        requirement.depends_on.clear();
    }
    else if (requirement.conflict.empty())
    {
        const bool value_option = requirement.allowed == 0 || option.allowed == 0;
        const std::uint8_t merged = requirement.allowed & option.allowed;
        if ((value_option &&
             (requirement.allowed != option.allowed || requirement.value != option.value)) ||
            (!value_option && merged == 0))
        {
            requirement.conflict = requirement.packages.front() + " wants " +
                                   describe_states(requirement.allowed, requirement.value) + ", " +
                                   package + " wants " +
                                   describe_states(option.allowed, option.value);
        }
        else
        {
            requirement.allowed = merged;
        }
    }
    if (std::ranges::find(requirement.packages, package) == requirement.packages.end())
    {
        requirement.packages.push_back(package);
    }
    if (!option.comment.empty() &&
        std::ranges::find(requirement.comments, option.comment) == requirement.comments.end())
    {
        requirement.comments.push_back(option.comment);
    }
}
} // namespace

bool is_kernel_node(const PackageNode &node)
{
    return node.xml_id == "ch-bootable-kernel" || node.node_id == "ch-bootable-kernel" ||
           node.node_id.ends_with(":ch-bootable-kernel");
}

KernelOptionAction kernel_option_action(std::uint8_t allowed)
{
    switch (allowed & kKernelStateAny)
    {
    case 0:
        return KernelOptionAction::Manual;
    case kKernelStateBuiltin:
        return KernelOptionAction::Enable;
    case kKernelStateModule:
        return KernelOptionAction::Module;
    case kKernelStateBuiltin | kKernelStateModule:
        return KernelOptionAction::EnableOrModule;
    case kKernelStateOff:
        return KernelOptionAction::Disable;
    case kKernelStateOff | kKernelStateModule:
        return KernelOptionAction::NotBuiltin;
    default:
        return KernelOptionAction::Optional;
    }
}

std::string kernel_states_marker(std::uint8_t allowed, std::string_view value)
{
    switch (allowed & kKernelStateAny)
    {
    case 0:
        return "(" + std::string(value) + ")";
    case kKernelStateBuiltin:
        return "[*]";
    case kKernelStateModule:
        return "<M>";
    case kKernelStateBuiltin | kKernelStateModule:
        return "<*/M>";
    case kKernelStateOff:
        return "[ ]";
    case kKernelStateOff | kKernelStateModule:
        return "< /M>";
    case kKernelStateOff | kKernelStateBuiltin:
        return "[ /*]";
    default:
        return "< /*/M>";
    }
}

std::string_view kernel_action_label(KernelOptionAction action)
{
    switch (action)
    {
    case KernelOptionAction::Enable:
        return "built in";
    case KernelOptionAction::Module:
        return "module";
    case KernelOptionAction::EnableOrModule:
        return "built in or module";
    case KernelOptionAction::Disable:
        return "off";
    case KernelOptionAction::NotBuiltin:
        return "off or module";
    case KernelOptionAction::Optional:
        return "optional";
    case KernelOptionAction::Manual:
        return "value to choose";
    case KernelOptionAction::Conflict:
        return "conflict";
    }
    return "optional";
}

int kernel_action_rank(KernelOptionAction action)
{
    switch (action)
    {
    case KernelOptionAction::Enable:
        return 0;
    case KernelOptionAction::EnableOrModule:
        return 1;
    case KernelOptionAction::Module:
        return 2;
    case KernelOptionAction::NotBuiltin:
        return 3;
    case KernelOptionAction::Disable:
        return 4;
    case KernelOptionAction::Manual:
        return 5;
    case KernelOptionAction::Optional:
        return 6;
    case KernelOptionAction::Conflict:
        return 7;
    }
    return 6;
}

std::string format_kernel_requirements(const std::vector<KernelRequirement> &requirements)
{
    if (requirements.empty())
    {
        return "The planned packages ask for no kernel options.\n";
    }
    std::vector<const KernelRequirement *> ordered;
    ordered.reserve(requirements.size());
    for (const KernelRequirement &requirement : requirements)
    {
        ordered.push_back(&requirement);
    }
    std::ranges::stable_sort(ordered, {}, [](const KernelRequirement *requirement)
                             { return kernel_action_rank(requirement->action); });
    std::string text;
    std::optional<KernelOptionAction> group;
    for (const KernelRequirement *requirement : ordered)
    {
        if (group != requirement->action)
        {
            group = requirement->action;
            std::string heading(kernel_action_label(requirement->action));
            heading.front() = static_cast<char>(std::toupper(heading.front()));
            text += (text.empty() ? "" : "\n") + heading + ":\n";
        }
        std::string packages;
        for (const std::string &package : requirement->packages)
        {
            packages += (packages.empty() ? "" : ", ") + package;
        }
        std::string symbol = "CONFIG_" + requirement->symbol;
        symbol.resize(std::max<std::size_t>(symbol.size(), 32), ' ');
        std::string marker = kernel_states_marker(requirement->allowed, requirement->value);
        marker.resize(std::max<std::size_t>(marker.size(), 8), ' ');
        text += std::format("  {} {} ({})\n", symbol, marker, packages);
        std::string where;
        for (const std::string &menu : requirement->menu_path)
        {
            where += menu + " > ";
        }
        text += "      " + where + requirement->prompt + "\n";
        if (!requirement->depends_on.empty())
        {
            text += "      only when CONFIG_" + requirement->depends_on + " is on\n";
        }
        for (const std::string &comment : requirement->comments)
        {
            text += "      # " + comment + "\n";
        }
        if (!requirement->conflict.empty())
        {
            text += "      " + requirement->conflict + "\n";
        }
    }
    return text;
}

std::vector<KernelRequirement>
consolidate_kernel_options(const std::vector<const PackageNode *> &packages)
{
    std::map<std::string, KernelRequirement> by_symbol;
    for (const PackageNode *package : packages)
    {
        for (const KernelOption &option : package->kernel_options)
        {
            merge_option(by_symbol[option.symbol], option, package->node_id);
        }
    }
    std::vector<KernelRequirement> requirements;
    requirements.reserve(by_symbol.size());
    for (auto &[symbol, requirement] : by_symbol)
    {
        requirement.action = requirement.conflict.empty()
                                 ? kernel_option_action(requirement.allowed)
                                 : KernelOptionAction::Conflict;
        if (!requirement.conflict.empty())
        {
            requirement.allowed = 0;
        }
        requirements.push_back(std::move(requirement));
    }
    return requirements;
}

std::vector<KernelRequirement> consolidate_kernel_options(const BuildPlan &plan)
{
    std::vector<const PackageNode *> packages;
    for (const std::string &node_id : plan.execution_order)
    {
        if (const auto node = plan.nodes.find(node_id); node != plan.nodes.end())
        {
            packages.push_back(&node->second);
        }
    }
    return consolidate_kernel_options(packages);
}

std::vector<std::string> kernel_option_settings(const std::vector<KernelRequirement> &requirements)
{
    std::vector<std::string> settings;
    for (const KernelRequirement &requirement : requirements)
    {
        const std::string_view word = setting_word(requirement.action);
        if (!word.empty())
        {
            std::string setting = requirement.symbol + " " + std::string(word);
            if (!requirement.depends_on.empty())
            {
                setting += " " + requirement.depends_on;
            }
            settings.push_back(std::move(setting));
        }
    }
    return settings;
}

std::string kernel_options_script(const std::vector<std::string> &settings)
{
    if (settings.empty())
    {
        return {};
    }
    std::string lines;
    for (const std::string &setting : settings)
    {
        lines += setting + "\n";
    }
    const std::string delimiter(kSettingsDelimiter);
    const std::string feed = " <<'" + delimiter + "'\n" + lines + delimiter + "\n";
    // Symbols and words come from kernel_option_settings(): Kconfig names
    // ([A-Z0-9_]) and fixed words, so the here-document needs no quoting.
    const std::string skip_unset_parent =
        "  if [ -n \"$alfs_parent\" ]; then\n"
        "    case \"$(./scripts/config --state \"$alfs_parent\")\" in y|m) ;; *) continue ;; esac\n"
        "  fi\n";
    return "while read -r alfs_symbol alfs_want alfs_parent; do\n" + skip_unset_parent +
           "  alfs_state=$(./scripts/config --state \"$alfs_symbol\")\n"
           "  case \"$alfs_want\" in\n"
           "    y) ./scripts/config --enable \"$alfs_symbol\" ;;\n"
           "    m) ./scripts/config --module \"$alfs_symbol\" ;;\n"
           "    n) ./scripts/config --disable \"$alfs_symbol\" ;;\n"
           "    ym) case \"$alfs_state\" in y|m) ;; *) ./scripts/config --enable "
           "\"$alfs_symbol\" ;; esac ;;\n"
           "    nm) if [ \"$alfs_state\" = y ]; then ./scripts/config --module "
           "\"$alfs_symbol\"; fi ;;\n"
           "  esac\n"
           "done" +
           feed +
           "make olddefconfig\n"
           "while read -r alfs_symbol alfs_want alfs_parent; do\n" +
           skip_unset_parent +
           "  alfs_state=$(./scripts/config --state \"$alfs_symbol\")\n"
           "  case \"$alfs_want:$alfs_state\" in\n"
           "    y:y|m:m|ym:y|ym:m|n:n|n:undef|nm:n|nm:m|nm:undef) ;;\n"
           "    *) echo \"[KERNEL-OPTIONS] CONFIG_$alfs_symbol is $alfs_state, wanted "
           "$alfs_want\" >&2 ;;\n"
           "  esac\n"
           "done" +
           feed;
}

std::string kernel_config_fragment(const std::vector<KernelRequirement> &requirements)
{
    std::string fragment = "# Kernel options asked for by the planned packages (alfs-next).\n";
    for (const KernelRequirement &requirement : requirements)
    {
        std::string packages;
        for (const std::string &package : requirement.packages)
        {
            packages += (packages.empty() ? "" : ", ") + package;
        }
        const std::string config = "CONFIG_" + requirement.symbol;
        if (!requirement.depends_on.empty() && requirement.action != KernelOptionAction::Optional &&
            requirement.action != KernelOptionAction::Conflict)
        {
            fragment += "# only with CONFIG_" + requirement.depends_on + ":\n";
        }
        switch (requirement.action)
        {
        case KernelOptionAction::Enable:
        case KernelOptionAction::EnableOrModule:
            fragment += config + "=y\n";
            break;
        case KernelOptionAction::Module:
        case KernelOptionAction::NotBuiltin:
            fragment += config + "=m\n";
            break;
        case KernelOptionAction::Disable:
            fragment += "# " + config + " is not set\n";
            break;
        case KernelOptionAction::Optional:
            fragment += std::format("# optional: {} ({})\n", config, packages);
            break;
        case KernelOptionAction::Manual:
            fragment +=
                std::format("# choose: {}=\"{}\" ({})\n", config, requirement.value, packages);
            break;
        case KernelOptionAction::Conflict:
            fragment += "# conflict: " + config + ": " + requirement.conflict + "\n";
            break;
        }
    }
    return fragment;
}

std::size_t apply_kernel_package_options(BuildPlan &plan)
{
    const std::vector<KernelRequirement> requirements = consolidate_kernel_options(plan);
    for (const KernelRequirement &requirement : requirements)
    {
        if (requirement.action == KernelOptionAction::Conflict)
        {
            plan.warnings.push_back("Kernel option CONFIG_" + requirement.symbol +
                                    " is left as configured: " + requirement.conflict);
        }
    }
    std::vector<std::string> settings = kernel_option_settings(requirements);
    const auto kernel = std::ranges::find_if(plan.nodes, [](const auto &entry)
                                             { return is_kernel_node(entry.second); });
    if (kernel == plan.nodes.end())
    {
        if (!settings.empty())
        {
            plan.warnings.push_back(
                "The planned packages ask for " + std::to_string(settings.size()) +
                " kernel options, but the plan builds no kernel; `alfs-builder kernel-options` "
                "lists them");
        }
        return 0;
    }
    kernel->second.kernel_settings = std::move(settings);
    return kernel->second.kernel_settings.size();
}

bool is_x86_32_kernel_cpu(std::string_view symbol)
{
    return std::ranges::find(kX86KernelCpus, symbol, &X86KernelCpu::symbol) != kX86KernelCpus.end();
}

bool x86_32_kernel_cpu_needs_i686(std::string_view symbol)
{
    const auto *const found = std::ranges::find(kX86KernelCpus, symbol, &X86KernelCpu::symbol);
    return found != kX86KernelCpus.end() && found->needs_i686;
}

std::string kernel_cpu_family(std::string_view target_arch, std::string_view preset_kernel_cpu)
{
    if (!is_x86_32_arch(target_arch))
        return {};
    if (!preset_kernel_cpu.empty())
        return std::string(preset_kernel_cpu);
    return target_arch == "i686" ? "M686" : "M586TSC";
}

std::vector<std::string> kernel_cpu_settings(std::string_view family)
{
    std::vector<std::string> settings;
    if (family.empty())
        return settings;
    settings.push_back(std::string(k64BitSymbol) + " n");
    settings.push_back(std::string(kHighMemorySymbol) + " y");
    const auto switch_off = [&](std::string_view symbol)
    {
        if (symbol != family)
            settings.push_back(std::string(symbol) + " n");
    };
    for (const X86KernelCpu &cpu : kX86KernelCpus)
        switch_off(cpu.symbol);
    for (const std::string_view symbol : kRemovedX86KernelCpus)
        switch_off(symbol);
    settings.push_back(std::string(family) + " y");
    return settings;
}

bool is_kernel_cpu_setting(std::string_view setting)
{
    const std::string_view symbol = setting_symbol(setting);
    return symbol == k64BitSymbol || symbol == kHighMemorySymbol ||
           is_any_x86_32_kernel_cpu(symbol);
}

std::string kernel_cpu_setting_family(const std::vector<std::string> &settings)
{
    for (const std::string &setting : settings)
    {
        const std::string_view symbol = setting_symbol(setting);
        if (is_any_x86_32_kernel_cpu(symbol) && setting == std::string(symbol) + " y")
            return std::string(symbol);
    }
    return {};
}

std::size_t apply_kernel_cpu_settings(BuildPlan &plan, std::string_view family)
{
    std::vector<std::string> settings = kernel_cpu_settings(family);
    const auto kernel = std::ranges::find_if(plan.nodes, [](const auto &entry)
                                             { return is_kernel_node(entry.second); });
    if (settings.empty() || kernel == plan.nodes.end())
        return 0;
    std::vector<std::string> &kernel_settings = kernel->second.kernel_settings;
    std::erase_if(kernel_settings,
                  [](const std::string &setting) { return is_kernel_cpu_setting(setting); });
    kernel_settings.insert(kernel_settings.end(), settings.begin(), settings.end());
    return settings.size();
}

} // namespace alfs::core
