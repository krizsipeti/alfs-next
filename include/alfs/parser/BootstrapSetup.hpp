#pragma once

#include "alfs/core/BuildPlan.hpp"

#include <filesystem>
#include <string_view>

namespace alfs::parser::bootstrap_setup
{
/// @brief Extracts Chapter 4 and Chapter 7 setup into a build plan.
/// @param book_root Root directory of the selected base book.
/// @param init_system Init system used to filter revision-specific XML.
/// @param plan Build plan receiving bootstrap and chroot setup.
/// @throws std::runtime_error If XML parsing or hostname validation fails.
void extract_bootstrap_setup(const std::filesystem::path &book_root, std::string_view init_system,
                             core::BuildPlan &plan);

} // namespace alfs::parser::bootstrap_setup
