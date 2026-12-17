#pragma once

/// @file
/// @brief Internal declarations shared by the PackageBrowserState*.cpp files; not installed.

#include "alfs/tui/PackageBrowserState.hpp"

#include "alfs/core/BookSource.hpp"

#include <array>
#include <string>
#include <string_view>

namespace alfs::tui
{
/// @brief Helpers shared between the PackageBrowserState implementation files.
namespace detail
{
/// @brief Books of the tabs after the base-book tab, in tab order.
constexpr std::array<core::BookSource, kBookTabCount - 1> kCompanionBooks = {
    core::BookSource::BLFS, core::BookSource::GLFS, core::BookSource::SLFS,
    core::BookSource::Custom};

/// @brief Removes a `/<member>` suffix from a selection ID.
/// @param selection Selection ID such as `blfs:xorg7-lib/libX11`.
/// @return The package node ID part.
/// @throws None.
std::string selection_package_id(std::string_view selection);

} // namespace detail
} // namespace alfs::tui
