#include "alfs/tui/KernelOptionList.hpp"

#include <algorithm>
#include <string>
#include <string_view>

namespace alfs::tui
{
namespace
{
/// @brief Removes the `book:` prefix of a node ID.
/// @param node_id Node ID such as `blfs:qemu`.
/// @return The part after the colon, or the ID when it has none.
/// @throws None.
std::string_view short_package_name(std::string_view node_id)
{
    const std::size_t colon = node_id.find(':');
    return colon == std::string_view::npos ? node_id : node_id.substr(colon + 1);
}

/// @brief Pads a text with spaces to a width.
/// @param text Text.
/// @param width Minimum width.
/// @return Padded text.
/// @throws None.
std::string pad(std::string text, std::size_t width)
{
    if (text.size() < width)
    {
        text.resize(width, ' ');
    }
    return text;
}

/// @brief Tells what the build does with a requirement, in one sentence.
/// @param requirement Requirement.
/// @return Sentence for the detail lines.
/// @throws None.
std::string build_effect(const core::KernelRequirement &requirement)
{
    switch (requirement.action)
    {
    case core::KernelOptionAction::Enable:
    case core::KernelOptionAction::Module:
    case core::KernelOptionAction::EnableOrModule:
    case core::KernelOptionAction::Disable:
    case core::KernelOptionAction::NotBuiltin:
        return "The kernel build sets it to " +
               std::string(core::kernel_action_label(requirement.action)) + ".";
    case core::KernelOptionAction::Optional:
        return "Left as configured: enable it if your hardware or use needs it.";
    case core::KernelOptionAction::Manual:
        return "Left as configured: the book shows the value \"" + requirement.value +
               "\"; set it in your kernel .config if you need it.";
    case core::KernelOptionAction::Conflict:
        return "Left as configured: the packages disagree.";
    }
    return {};
}
} // namespace

std::vector<core::KernelRequirement>
list_kernel_requirements(const std::vector<core::PackageNode> &packages,
                         const std::function<bool(const core::PackageNode &)> &wanted)
{
    std::vector<const core::PackageNode *> listed;
    for (const core::PackageNode &package : packages)
    {
        if (!package.kernel_options.empty() && wanted(package))
        {
            listed.push_back(&package);
        }
    }
    std::vector<core::KernelRequirement> requirements = core::consolidate_kernel_options(listed);
    std::ranges::stable_sort(requirements, {}, [](const core::KernelRequirement &requirement)
                             { return core::kernel_action_rank(requirement.action); });
    return requirements;
}

std::string kernel_option_row(const core::KernelRequirement &requirement)
{
    std::string packages;
    for (const std::string &package : requirement.packages)
    {
        packages += (packages.empty() ? "" : ", ") + std::string(short_package_name(package));
    }
    std::string row = pad(std::string(core::kernel_action_label(requirement.action)), 19) +
                      pad(core::kernel_states_marker(requirement.allowed, requirement.value), 8) +
                      "CONFIG_" + requirement.symbol + "  (" + packages + ")";
    if (!requirement.depends_on.empty())
    {
        row += "  if CONFIG_" + requirement.depends_on;
    }
    return row;
}

std::vector<std::string> kernel_option_details(const core::KernelRequirement &requirement)
{
    std::string where;
    for (const std::string &menu : requirement.menu_path)
    {
        where += menu + " > ";
    }
    std::vector<std::string> lines = {where + requirement.prompt};
    std::string packages;
    for (const std::string &package : requirement.packages)
    {
        packages += (packages.empty() ? "" : ", ") + package;
    }
    lines.push_back("Asked for by " + packages);
    if (!requirement.depends_on.empty())
    {
        lines.push_back("Only when CONFIG_" + requirement.depends_on + " is on.");
    }
    for (const std::string &comment : requirement.comments)
    {
        lines.push_back("Book: " + comment);
    }
    if (!requirement.conflict.empty())
    {
        lines.push_back("Conflict: " + requirement.conflict);
    }
    lines.push_back(build_effect(requirement));
    return lines;
}

} // namespace alfs::tui
