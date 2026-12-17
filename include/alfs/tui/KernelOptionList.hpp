#pragma once

#include "alfs/core/KernelOptions.hpp"
#include "alfs/core/PackageNode.hpp"

#include <functional>
#include <string>
#include <vector>

namespace alfs::tui
{

/// @brief Merges the kernel options of the wanted packages for the Kernel Options page.
///
/// @param packages Every loaded package (with `kernel_options`).
/// @param wanted Tells whether a package is selected or pulled in by the selection.
/// @return Requirements ordered by core::kernel_action_rank(), then by symbol.
/// @throws Whatever @p wanted throws.
[[nodiscard]] std::vector<core::KernelRequirement>
list_kernel_requirements(const std::vector<core::PackageNode> &packages,
                         const std::function<bool(const core::PackageNode &)> &wanted);

/// @brief Formats one requirement as a list row: action, marker, symbol, and packages.
///
/// @details Example: `built in or module  <*/M>   CONFIG_KVM  (qemu)`; the
/// packages are named without their book prefix, a condition is shown as
/// `if CONFIG_X`.
///
/// @param requirement Consolidated requirement.
/// @return One line.
/// @throws None.
[[nodiscard]] std::string kernel_option_row(const core::KernelRequirement &requirement);

/// @brief Describes one requirement for the detail lines below the list.
///
/// @param requirement Consolidated requirement.
/// @return Menu location and prompt, the asking packages, the condition,
///         the book comments, the conflict, and what the build does.
/// @throws None.
[[nodiscard]] std::vector<std::string>
kernel_option_details(const core::KernelRequirement &requirement);

} // namespace alfs::tui
