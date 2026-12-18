#pragma once

#include "alfs/runner/BuildReport.hpp"
#include "alfs/runner/BuildStatus.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string_view>

namespace alfs::runner
{

/// @brief Names a resume action as the event stream writes it.
/// @param action Node action.
/// @return `skip`, `build`, or `rebuild`.
/// @throws None.
[[nodiscard]] std::string_view build_node_action_name(BuildNodeAction action);

/// @brief Parses a resume action name written by `build_node_action_name`.
/// @param name `skip`, `build`, or `rebuild`.
/// @return The action, or nothing for an unknown name.
/// @throws None.
[[nodiscard]] std::optional<BuildNodeAction> parse_build_node_action(std::string_view name);

/// @brief Converts a status report into the `report` object of the `build_status` event.
/// @param report Report of `inspect_build_status`.
/// @return JSON object; the fields are documented in docs/events.md "Machine-readable events".
/// @throws None.
[[nodiscard]] nlohmann::json build_status_to_json(const BuildStatusReport &report);

/// @brief Reads a status report written by `build_status_to_json`.
/// @details Missing or mistyped fields keep their defaults and nodes with an
/// unknown action are read as `Build`, so a newer writer stays readable.
/// @param object Object of the `build_status` event's `report` field.
/// @return The report; empty when @p object is not an object.
/// @throws None.
[[nodiscard]] BuildStatusReport build_status_from_json(const nlohmann::json &object);

/// @brief Converts a build report into the `report` object of the `build_report` event.
/// @param report Report of `generate_build_report`.
/// @return JSON object; absent measurements are written as `null`.
/// @throws None.
[[nodiscard]] nlohmann::json build_report_to_json(const BuildReport &report);

/// @brief Reads a build report written by `build_report_to_json`.
/// @details Missing or mistyped fields keep their defaults; `null` leaves an optional unset.
/// @param object Object of the `build_report` event's `report` field.
/// @return The report; empty when @p object is not an object.
/// @throws None.
[[nodiscard]] BuildReport build_report_from_json(const nlohmann::json &object);

} // namespace alfs::runner
