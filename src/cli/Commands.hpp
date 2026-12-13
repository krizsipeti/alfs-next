#pragma once

#include <CLI/CLI.hpp>

#include <functional>
#include <vector>

namespace alfs::cli
{

/// @brief A registered `alfs-builder` subcommand and the action that runs it.
///
/// @details Each subcommand owns its parsed options (captured by @ref run),
/// so subcommands never share option state.
struct Command
{
    /// @brief CLI11 subcommand; it is parsed when the user selected it.
    CLI::App *subcommand = nullptr;

    /// @brief Runs the parsed subcommand and returns the process exit code.
    std::function<int()> run;
};

/// @brief Registers every subcommand on @p app in help-listing order.
///
/// @param app Root CLI application.
/// @return Registered subcommands with their actions.
/// @throws CLI::Error If an option definition is invalid.
[[nodiscard]] std::vector<Command> register_commands(CLI::App &app);

/// @brief Registers `fetch`: clone or update the XML book repositories.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_fetch_command(CLI::App &app);

/// @brief Registers `menu`: the interactive TUI configurator.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_menu_command(CLI::App &app);

/// @brief Registers `check`: run a book's host requirements script.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_check_command(CLI::App &app);

/// @brief Registers `doctor`: check host programs and kernel features.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_doctor_command(CLI::App &app);

/// @brief Registers `plan`: resolve the books into a build-plan directory.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_plan_command(CLI::App &app);

/// @brief Registers `build`: execute a build plan in the sandbox.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_build_command(CLI::App &app);

/// @brief Registers `status`: inspect progress and preview `--resume`.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_status_command(CLI::App &app);

/// @brief Registers `installed`: list the target's installed-package database.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_installed_command(CLI::App &app);

/// @brief Registers `add`: install add-on packages into an existing system.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_add_command(CLI::App &app);

/// @brief Registers `remove`: uninstall packages using their manifests.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_remove_command(CLI::App &app);

/// @brief Registers `report`: actual vs. estimated SBU and disk usage.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_report_command(CLI::App &app);

/// @brief Registers `files`: list a package's tracked files.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_files_command(CLI::App &app);

/// @brief Registers `owner`: find the package that owns a path.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_owner_command(CLI::App &app);

/// @brief Registers `pack`: export binary packages from manifests.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_pack_command(CLI::App &app);

/// @brief Registers `prefetch`: download and verify all plan sources.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_prefetch_command(CLI::App &app);

/// @brief Registers `image`: create a bootable disk image from a rootfs.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_image_command(CLI::App &app);

} // namespace alfs::cli
