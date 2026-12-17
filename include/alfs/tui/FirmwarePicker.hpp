#pragma once

#include "alfs/runner/FirmwareRefs.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::tui
{
/// @brief What the menu has learned about a firmware repository's branches and tags.
struct FirmwareRefState
{
    /// @brief A `git ls-remote` is running on the background thread.
    bool loading = false;
    /// @brief Why the last listing failed; empty otherwise.
    std::string error;
    /// @brief Listed refs, once a listing succeeded.
    std::optional<std::vector<runner::FirmwareRef>> refs;
};

/// @brief What picking a row of the firmware revision list does.
enum class FirmwarePickAction : std::uint8_t
{
    /// @brief Stores `value` (empty: the newest release).
    Store,
    /// @brief Opens the text dialog for a typed revision.
    Custom,
    /// @brief Lists the branches and tags again.
    Retry,
    /// @brief Nothing (a progress line).
    None
};

/// @brief One row of the firmware revision list.
struct FirmwarePickEntry
{
    FirmwarePickAction action = FirmwarePickAction::None;
    /// @brief Revision stored by FirmwarePickAction::Store.
    std::string value;
    /// @brief Text shown in the list.
    std::string row;
};

/// @brief Builds the firmware revision list, like the book revision picker.
/// @details The newest release (the default) comes first, then the listing
/// progress or its error with a retry row, the release tags newest first, the
/// branches, and "Custom value...".
/// @param repo Repository.
/// @param state Listing state of the repository.
/// @return Rows in display order.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::vector<FirmwarePickEntry> firmware_pick_entries(runner::FirmwareRepo repo,
                                                                   const FirmwareRefState &state);

/// @brief Returns the row to highlight when the list opens.
/// @param entries Rows from firmware_pick_entries().
/// @param current Configured revision.
/// @return The row storing @p current, else "Custom value..." for a value that is not listed.
/// @throws None.
[[nodiscard]] int initial_firmware_pick(const std::vector<FirmwarePickEntry> &entries,
                                        std::string_view current);

/// @brief Describes how a configured revision resolves, for the setting row.
/// @param repo Repository.
/// @param state Listing state of the repository.
/// @param current Configured revision.
/// @return `→ 20261124` for the newest release, `branch` or `tag` once listed; else empty.
/// @throws std::bad_alloc If memory runs out.
[[nodiscard]] std::string firmware_revision_status(runner::FirmwareRepo repo,
                                                   const FirmwareRefState &state,
                                                   std::string_view current);
} // namespace alfs::tui
