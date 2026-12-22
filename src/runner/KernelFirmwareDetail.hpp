#pragma once

/// @file
/// @brief Internal declarations shared by the KernelFirmware*.cpp files; not installed.

#include <string_view>

namespace alfs::runner::detail
{
/// @brief Validates one firmware blob path strictly against traversal and malformed input.
///
/// Rejects empty entries, leading `/`, backslashes, NUL bytes, empty path
/// components, and `.` or `..` components.
///
/// @param entry Candidate blob path relative to the firmware directory.
/// @return None.
/// @throws std::runtime_error If the entry is empty or unsafe.
void validate_firmware_entry(std::string_view entry);
} // namespace alfs::runner::detail
