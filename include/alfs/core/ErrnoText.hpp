#pragma once

#include <string>
#include <system_error>

namespace alfs::core
{
/// @brief Describes an errno value, safely from any thread.
///
/// @details Use instead of `std::strerror`, which may share one buffer between
/// threads. Save `errno` right after the failing call and pass the copy: an
/// argument evaluated later in the same expression may change `errno`.
///
/// @param error An errno value, such as `EACCES`.
/// @return The system's message for @p error (e.g. "Permission denied").
/// @throws std::bad_alloc If the message cannot be allocated.
[[nodiscard]] inline std::string errno_text(int error)
{
    return std::generic_category().message(error);
}
} // namespace alfs::core
