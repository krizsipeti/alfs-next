#include "alfs/tui/KernelOptionList.hpp"

#include <ftxui/component/component.hpp>

#include <string>
#include <utility>
#include <vector>

#include "ConfigMenuDetail.hpp"

namespace alfs::tui
{
using namespace ftxui;
using namespace detail;

/// @brief Creates the `[system].kernel_package_options` checkboxes and the empty option list.
///
/// @details Both checkboxes edit `config_.kernel_package_options`; the list
/// rows depend on the package selection, so refresh_kernel_options() fills
/// them when the page opens.
///
/// @throws None.
void ConfigMenu::Session::build_kernel_option_controls()
{
    const std::string label = "Turn on the kernel options the packages ask for";
    kernel_package_options_checkbox_ =
        Checkbox(label, &config_.kernel_package_options, mc_checkbox_option());
    kernel_options_page_checkbox_ =
        Checkbox(label, &config_.kernel_package_options, mc_checkbox_option());
    MenuOption option;
    option.entries_option.transform = mc_menu_entry;
    kernel_option_menu_ = Menu(&kernel_option_rows_, &kernel_option_index_, option);
}

/// @brief Lists the kernel options of the selected and pulled-in packages.
///
/// @details Keeps the focused row when it is still in range.
///
/// @throws None.
void ConfigMenu::Session::refresh_kernel_options()
{
    kernel_requirements_ = list_kernel_requirements(
        available_packages_,
        [this](const core::PackageNode &package)
        {
            return browser_.package_selection(package) != SelectionState::None ||
                   browser_.is_implied(package.node_id);
        });
    kernel_option_rows_.clear();
    for (const core::KernelRequirement &requirement : kernel_requirements_)
    {
        kernel_option_rows_.push_back(kernel_option_row(requirement));
    }
    if (std::cmp_greater_equal(kernel_option_index_, kernel_option_rows_.size()))
    {
        kernel_option_index_ = 0;
    }
}

} // namespace alfs::tui
