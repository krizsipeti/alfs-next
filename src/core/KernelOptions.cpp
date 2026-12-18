#include "alfs/core/KernelOptions.hpp"

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/PackageNode.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace alfs::core
{
namespace
{
/// @brief Delimiter of the here-document that feeds the settings to the shell loops.
constexpr std::string_view kSettingsDelimiter = "ALFS_KERNEL_OPTIONS_EOF";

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

} // namespace alfs::core
