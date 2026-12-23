#pragma once

#include <CLI/CLI.hpp>

#include <functional>
#include <memory>
#include <string>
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

/// @brief Registers the global `--events <path|fd:N>` option on the root application.
///
/// @details The option is given before the subcommand; see `runner::EventStream`.
///
/// @param app Root CLI application.
/// @return Receives the target after parsing; empty when the option is not given.
/// @throws CLI::Error If the option definition is invalid.
[[nodiscard]] std::shared_ptr<std::string> register_events_option(CLI::App &app);

/// @brief Runs the subcommand the user selected, framed by `started` and `finished` events.
///
/// @details Opens the event stream when @p events_target is not empty. A fatal
/// error is printed, written as an `error` message event, and ends with exit
/// code 1.
///
/// @param commands Registered subcommands; the parsed one runs.
/// @param events_target `--events` target, or empty.
/// @param argv Program and arguments as given, for the `started` event.
/// @return The subcommand's exit code; 1 on a fatal error; 0 when none was parsed.
/// @throws None.
[[nodiscard]] int run_parsed_command(const std::vector<Command> &commands,
                                     const std::string &events_target,
                                     const std::vector<std::string> &argv);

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

/// @brief Registers `kernel-options`: the kernel options the planned packages ask for.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_kernel_options_command(CLI::App &app);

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

/// @brief Registers `deploy`: copy a staged rootfs onto its mounted target.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_deploy_command(CLI::App &app);

/// @brief Registers `prefetch`: download and verify all plan sources.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_prefetch_command(CLI::App &app);

/// @brief Registers `custom-add`: write the recipe of a package that follows an upstream
///        project, from the project's address.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_custom_add_command(CLI::App &app);

/// @brief Registers `custom-update`: look up and lock the upstream releases of tracked
///        custom packages.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_custom_update_command(CLI::App &app);

/// @brief Registers `image`: create a bootable disk image from a rootfs.
/// @param app Root CLI application.
/// @return The registered subcommand.
[[nodiscard]] Command register_image_command(CLI::App &app);

} // namespace alfs::cli
