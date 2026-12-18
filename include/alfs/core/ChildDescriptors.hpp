#pragma once

/// @file ChildDescriptors.hpp
/// @brief Keeps inherited descriptors out of programs a forked child executes.
///
/// @details Another thread may open a descriptor without close-on-exec
/// (std::fstream does) right before a fork, and bwrap passes every open
/// descriptor on into the sandbox. A forked child therefore closes, or marks
/// close-on-exec, everything above standard error before it executes a
/// program. Both functions are async-signal-safe.

#include <climits>

#include <fcntl.h>
#include <linux/close_range.h>
#include <unistd.h>

namespace alfs::core
{
/// @brief Returns the highest descriptor number worth visiting without close_range().
/// @return One past the last descriptor to visit.
/// @throws None.
inline int descriptor_limit() noexcept
{
    const long limit = ::sysconf(_SC_OPEN_MAX);
    return limit > 0 && limit < (1L << 20) ? static_cast<int>(limit) : 1 << 20;
}

/// @brief Closes every descriptor from @p first upwards.
/// @param first Lowest descriptor to close, normally 3.
/// @throws None.
inline void close_descriptors_from(int first) noexcept
{
    if (::close_range(static_cast<unsigned>(first), ~0U, 0) == 0)
        return;
    for (int descriptor = first, last = descriptor_limit(); descriptor < last; ++descriptor)
        (void)::close(descriptor);
}

/// @brief Marks every descriptor from @p first upwards close-on-exec.
///
/// @details For a child that still needs a descriptor until exec, such as a
/// pipe that reports an exec failure.
///
/// @param first Lowest descriptor to mark, normally 3.
/// @throws None.
inline void close_descriptors_on_exec_from(int first) noexcept
{
    if (::close_range(static_cast<unsigned>(first), ~0U, CLOSE_RANGE_CLOEXEC) == 0)
        return;
    for (int descriptor = first, last = descriptor_limit(); descriptor < last; ++descriptor)
        (void)::fcntl(descriptor, F_SETFD, FD_CLOEXEC); // NOLINT(cppcoreguidelines-pro-type-vararg)
}
} // namespace alfs::core
