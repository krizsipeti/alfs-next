#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/runner/EventStream.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Commands.hpp"
#include "SpecOptions.hpp"

namespace alfs::cli
{

namespace
{
/// @brief Counts the requirements that have an action.
/// @param requirements Consolidated requirements.
/// @param action Action to count.
/// @return Number of entries with @p action.
/// @throws None.
std::size_t count_action(const std::vector<core::KernelRequirement> &requirements,
                         core::KernelOptionAction action)
{
    return static_cast<std::size_t>(
        std::ranges::count_if(requirements, [action](const core::KernelRequirement &requirement)
                              { return requirement.action == action; }));
}

/// @brief Writes the Kconfig fragment of the requirements.
/// @param path Destination file; replaced.
/// @param requirements Consolidated requirements.
/// @throws std::runtime_error If the file cannot be written.
void write_fragment(const std::string &path,
                    const std::vector<core::KernelRequirement> &requirements)
{
    std::ofstream output(path, std::ios::trunc);
    output << core::kernel_config_fragment(requirements);
    output.close();
    if (!output)
    {
        throw std::runtime_error("Unable to write the kernel config fragment " + path);
    }
}

/// @brief Lists the kernel options of a plan's packages and writes them as a `summary` event.
///
/// @details The options come from every node of the plan, whether or not
/// `[system].kernel_package_options` made the kernel node apply them; the
/// summary says which is the case.
///
/// @param values Values of the options described by `core::kernel_options_command_spec()`.
/// @return Exit code 0.
/// @throws std::runtime_error If the plan cannot be read or the fragment cannot be written.
int run_kernel_options(const core::OptionValues &values)
{
    const core::BuildPlan plan = core::load_build_plan(values.text("plan"));
    const std::vector<core::KernelRequirement> requirements =
        core::consolidate_kernel_options(plan);
    std::size_t applied = 0;
    bool has_kernel = false;
    std::string processor_family;
    for (const auto &[node_id, node] : plan.nodes)
    {
        if (core::is_kernel_node(node))
        {
            has_kernel = true;
            // The 32-bit settings (the processor family, CONFIG_64BIT, and
            // CONFIG_HIGHMEM4G) are not package options.
            applied = static_cast<std::size_t>(
                std::ranges::count_if(node.kernel_settings, [](const std::string &setting)
                                      { return !core::is_kernel_cpu_setting(setting); }));
            processor_family = core::kernel_cpu_setting_family(node.kernel_settings);
        }
    }
    std::cout << core::format_kernel_requirements(requirements);
    const std::string status =
        !has_kernel    ? "no kernel in the plan"
        : applied == 0 ? "not applied (set [system].kernel_package_options and plan again)"
                       : std::to_string(applied) + " applied by the kernel build";
    std::cout << "\nKernel build: " << status << "\n";
    if (!processor_family.empty())
    {
        std::cout << "Kernel processor family: CONFIG_" << processor_family
                  << " (32-bit kernel: CONFIG_64BIT off, CONFIG_HIGHMEM4G on)\n";
    }
    const std::string fragment = values.text("fragment");
    if (!fragment.empty())
    {
        write_fragment(fragment, requirements);
        std::cout << "Wrote " << fragment << "\n";
    }

    std::vector<std::string> notes;
    for (const core::KernelRequirement &requirement : requirements)
    {
        if (requirement.action == core::KernelOptionAction::Conflict)
        {
            notes.push_back("CONFIG_" + requirement.symbol + ": " + requirement.conflict);
        }
    }
    runner::EventStream::process().summary(
        "Kernel options of " + values.text("plan"),
        {{"Options", std::to_string(requirements.size())},
         {"Set by the build",
          std::to_string(requirements.size() -
                         count_action(requirements, core::KernelOptionAction::Optional) -
                         count_action(requirements, core::KernelOptionAction::Manual) -
                         count_action(requirements, core::KernelOptionAction::Conflict))},
         {"Optional",
          std::to_string(count_action(requirements, core::KernelOptionAction::Optional))},
         {"Values to choose",
          std::to_string(count_action(requirements, core::KernelOptionAction::Manual))},
         {"Conflicts",
          std::to_string(count_action(requirements, core::KernelOptionAction::Conflict))},
         {"Kernel build", status}},
        notes);
    return 0;
}
} // namespace

Command register_kernel_options_command(CLI::App &app)
{
    auto values = std::make_shared<core::OptionValues>();
    CLI::App *command = add_spec_subcommand(app, core::kernel_options_command_spec(), values);
    return {.subcommand = command, .run = [values] { return run_kernel_options(*values); }};
}

} // namespace alfs::cli
