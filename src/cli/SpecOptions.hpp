#pragma once

#include "alfs/core/CommandSpec.hpp"

#include <CLI/CLI.hpp>

#include <memory>

namespace alfs::cli
{

/// @brief Adds a subcommand and registers its options from a `CommandSpec`.
///
/// @details Every option of @p spec becomes a CLI11 option that stores its
/// text in @p values when given; @p values starts with the spec's defaults.
/// Choice and List options are checked against `OptionSpec::choices`, a List
/// also accepts comma-separated values, Integer options must be whole numbers.
///
/// @param app Root CLI application.
/// @param spec Subcommand description; must outlive @p app.
/// @param values Receives the parsed values; reset to the defaults here.
/// @return The new subcommand.
/// @throws CLI::Error If an option definition is invalid.
[[nodiscard]] CLI::App *add_spec_subcommand(CLI::App &app, const core::CommandSpec &spec,
                                            const std::shared_ptr<core::OptionValues> &values);

} // namespace alfs::cli
