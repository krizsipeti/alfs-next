// The package parts of the Commands tab: the installed-package picker and the preview runs.

#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/CommandSpec.hpp"
#include "alfs/runner/InstalledDatabase.hpp"

#include <ftxui/dom/elements.hpp>

#include <algorithm>
#include <exception>
#include <optional>
#include <string>
#include <vector>

#include "CommandsPage.hpp"

using ftxui::Element;
using ftxui::Event;

namespace alfs::tui
{

/// @brief Lists the values the picker of an option offers.
///
/// @details A `plan-node` picker lists the build plan named by the form's
/// `--plan` (or the default plan); an `installed-package` picker lists the
/// installed database of the form's `--rootfs`, or of `/` with `--live`.
///
/// @param option Option index.
/// @return Node IDs with their titles; empty when the source cannot be read
///         (`message_` then says why).
/// @throws None.
std::vector<PlanNodeChoice> CommandsPage::picker_choices(std::size_t option)
{
    std::vector<PlanNodeChoice> choices;
    try
    {
        if (form().spec().options.at(option).picker == core::kInstalledPackagePicker)
        {
            const std::optional<std::size_t> live = option_index("live");
            const std::optional<std::size_t> rootfs = option_index("rootfs");
            std::string target = rootfs ? form().value(*rootfs) : "/mnt/lfs";
            if (live && form().value(*live) == "true")
            {
                target = "/";
            }
            for (const auto &[id, package] : runner::load_installed_database(target).packages)
            {
                choices.push_back({.id = id, .name = package.name + " " + package.version});
            }
            return choices;
        }
        const std::optional<std::size_t> plan_option = option_index("plan");
        const core::BuildPlan plan = core::load_build_plan(
            plan_option ? form().value(*plan_option) : std::string(core::kDefaultPlanDirectory));
        for (const std::string &id : plan.execution_order)
        {
            choices.push_back({.id = id, .name = plan.nodes.at(id).name});
        }
    }
    catch (const std::exception &error)
    {
        message_ = "Cannot list the packages: " + std::string(error.what());
    }
    return choices;
}

/// @brief Stores the node the picker chose: replaces a Text value, adds to a List.
/// @param node_id Chosen node ID.
/// @throws None.
void CommandsPage::pick_node(const std::string &node_id)
{
    const core::OptionSpec &option = form().spec().options.at(picker_option_);
    std::string value = node_id;
    if (option.type == core::OptionType::List)
    {
        std::vector<std::string> entries = core::split_option_list(form().value(picker_option_));
        if (std::ranges::find(entries, node_id) == entries.end())
        {
            entries.push_back(node_id);
        }
        value.clear();
        for (const std::string &entry : entries)
        {
            value += (value.empty() ? "" : " ") + entry;
        }
    }
    static_cast<void>(form().set_value(picker_option_, value));
}

/// @brief Returns the headline of the open picker.
/// @return Question naming the option.
/// @throws None.
std::string CommandsPage::picker_title() const
{
    const core::OptionSpec &option = form().spec().options.at(picker_option_);
    if (option.picker == core::kInstalledPackagePicker)
    {
        return " WHICH INSTALLED PACKAGE? (" + option.name +
               (option.type == core::OptionType::List ? ", Enter adds one" : "") + ") ";
    }
    return " STOP BEFORE WHICH PACKAGE? (--" + option.name + ") ";
}

/// @brief Tells whether the selected command runs as a `--dry-run` preview first.
/// @return True for a command with a `preview_flag` that the form does not already set.
/// @throws None.
bool CommandsPage::needs_preview() const
{
    const std::string &flag = form().spec().preview_flag;
    if (flag.empty())
    {
        return false;
    }
    const std::optional<std::size_t> index = option_index(flag);
    return !index || form().value(*index) != "true";
}

/// @brief Returns the arguments the menu adds to a run confirmed after its preview.
/// @return `--<confirm_flag>` when the command has one and the options it needs are set.
/// @throws None.
std::vector<std::string> CommandsPage::confirmed_arguments() const
{
    const std::string &flag = form().spec().confirm_flag;
    const std::optional<std::size_t> index = flag.empty() ? std::nullopt : option_index(flag);
    if (!index || !form().applies(*index) || form().value(*index) == "true")
    {
        return {};
    }
    return {"--" + flag};
}

/// @brief Handles a key while the result of a preview asks whether to apply it.
///
/// @details y runs the command without `--dry-run`; the scroll keys and Tab
/// move through the preview and keep the question; any other key cancels.
///
/// @param event Key event.
/// @return Always true.
/// @throws None.
bool CommandsPage::handle_apply_key(const Event &event)
{
    if (event == Event::Character('y') || event == Event::Character('Y'))
    {
        prompt_ = RunPrompt::None;
        launch_job(confirmed_arguments(), false);
        return true;
    }
    const bool browse = event == Event::ArrowUp || event == Event::ArrowDown ||
                        event == Event::PageUp || event == Event::PageDown ||
                        event == Event::Home || event == Event::End || event == Event::Tab;
    if (browse)
    {
        static_cast<void>(handle_output_key(event));
        return true;
    }
    prompt_ = RunPrompt::None;
    message_ = form().spec().name + " was not run; the preview changed nothing.";
    return true;
}

/// @brief Renders the question below a preview's result.
/// @return The question, the wrapped command line, and the keys.
/// @throws None.
Element CommandsPage::render_apply_bar() const
{
    using namespace ftxui;
    std::string command = form().command_line("alfs-builder");
    for (const std::string &argument : confirmed_arguments())
    {
        command += " " + argument;
    }
    return vbox({text(" APPLY? The preview above changed nothing. y runs:") | bold |
                     bgcolor(Color::Red) | color(Color::White),
                 paragraph(" $ " + command) | bold,
                 text(" y apply   Up/Down/PgUp/PgDn/Tab browse the preview   any other key "
                      "cancels") |
                     dim});
}

} // namespace alfs::tui
